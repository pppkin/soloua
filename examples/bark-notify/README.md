# bark-notify

Turn-end Bark push notification plugin for Soloua.
It notifies your phone when a main-agent turn ends and Soloua is waiting for
your next input. Subagent child turns are ignored.

## Build and install

From this directory (or adjust paths):

```sh
mkdir -p ~/.config/soloua/plugins
cc -shared -fPIC -I../.. $(pkg-config --cflags json-c) \
   -o ~/.config/soloua/plugins/bark-notify.so \
   bark-notify.c $(pkg-config --libs json-c) -lcurl
```

On macOS use `-dynamiclib` instead of `-shared` and place the result in
`~/.config/soloua/plugins/bark-notify.so` or `.dylib` (create the directory
if it does not exist; the linker will fail with `No such file or directory`
otherwise).

Copy `bark-notify.json.example` to `~/.config/soloua/bark-notify.json` and set
your Bark key.

## Config

- `enabled`: send notifications (default `true`).
- `server`: Bark server base URL (default `https://api.day.app`).
- `key`: Bark device key; no notifications are sent when empty.
- `group`: Bark group (default `soloua`).
- `minRunSeconds`: skip turns shorter than this (default `8`).
- `onSettled`: send on turn end (default `true`).
- `showProject`: prefix the title with the working directory name (default `true`).
